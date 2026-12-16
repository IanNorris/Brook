// Host tests for the RTX monitor standby state machine (nv_display_standby.h)
// against a mock DP sink (AUX/DPCD power + lane status) and retrain tiers.
#include "nv_display_standby.h"
#include "nv_direct_admission.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace brook::nvdisp;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

struct MockSink {
    bool hpd = true, eligible = true;
    uint8_t power = 1;
    bool trained = true;
    bool keepLinkInD3 = false;      // a sink that keeps CR/EQ through D3
    int powerFailures = 0;          // AUX writes that fail before one succeeds
    int d0Lag = 0;                  // D0 readbacks that still show D3
    int retrainFailures = 0;        // retrain attempts that fail first
    int dropAfterChecks = -1;       // link reads after which the link drops once
    bool paused = false;
    unsigned pauses = 0, resumes = 0, retrains = 0, fallbacks = 0, powerWrites = 0, linkReads = 0;
};

struct MockOps {
    MockSink sink[2];
    std::string log;
    bool Eligible(unsigned h) { return sink[h].eligible && sink[h].hpd && sink[h].trained && !sink[h].paused; }
    bool SinkPresent(unsigned h) { return sink[h].hpd; }
    void Pause(unsigned h) { sink[h].paused = true; ++sink[h].pauses; }
    void Resume(unsigned h) { sink[h].paused = false; ++sink[h].resumes; }
    int Power(unsigned h, uint8_t value, uint8_t& readback)
    {
        auto& s = sink[h];
        ++s.powerWrites;
        if (!s.hpd) return -6;
        if (s.powerFailures > 0) { --s.powerFailures; return -11; }
        if (value == 2) { s.power = 2; if (!s.keepLinkInD3) s.trained = false; }
        if (value == 1) {
            if (s.d0Lag > 0) { --s.d0Lag; readback = 2; return 0; }
            s.power = 1;
        }
        readback = s.power;
        return 0;
    }
    int Link(unsigned h, uint8_t (&status)[4], unsigned& lanes)
    {
        auto& s = sink[h];
        ++s.linkReads;
        if (!s.hpd) return -6;
        if (s.dropAfterChecks >= 0 && s.dropAfterChecks-- == 0) s.trained = false;
        lanes = 4;
        const uint8_t v = s.trained && s.power == 1 ? 0x77 : 0x00;
        status[0] = status[1] = v;
        status[2] = v ? 0x01 : 0x00;
        status[3] = 0;
        return 0;
    }
    int Retrain(unsigned h, const char*& tier)
    {
        auto& s = sink[h];
        ++s.retrains;
        tier = "native";
        if (s.retrainFailures > 0) { --s.retrainFailures; return -5; }
        if (s.power != 1) return -6;
        s.trained = true;
        return 0;
    }
    void Fallback(unsigned h) { ++sink[h].fallbacks; }
    void Log(const char* format, ...)
    {
        char line[256];
        va_list args;
        va_start(args, format);
        std::vsnprintf(line, sizeof(line), format, args);
        va_end(args);
        log += line;
    }
};

using Machine = DisplayStandby<MockOps>;

static void Run(Machine& m, MockOps& ops, uint64_t& now, uint64_t ms, uint64_t seq, bool inhibited = false)
{
    for (uint64_t end = now + ms; now < end; now += 100) m.Tick(ops, now, seq, inhibited);
}

static void DirectPolicyAcrossStandby()
{
    Machine m; MockOps ops;
    uint64_t now=1000;
    DirectAdmission policy;
    policy.Observe(7,8);
    CHECK(policy.Enable(7,8,3,0,0));
    unsigned probes=0;
    auto refresh=[&](DirectAdmission& p,uint32_t paused=0,bool idle=false) {
        const uint32_t unavailable=m.BlankedMask()|paused;
        p.RefreshDisplay(7,8,3u&~unavailable,0,0,0,now,m,unavailable,paused,idle,
            [&](unsigned h){
                ++probes;
                // Standby pauses the sink, not the underlying presenter or HPD.
                return ops.sink[h].eligible && ops.sink[h].hpd;
            });
    };
    m.SetTimeout(ops,600,now);
    m.SetEnabled(ops,true,now);
    Run(m,ops,now,601000,1);
    CHECK(m.BlankedMask()==3 && m.OwnedMask()==3);
    refresh(policy);
    CHECK(policy.standbyPending && !policy.Admit(7,8));
    for(unsigned fault=0;fault<4;++fault) {
        auto failed=policy;
        ops.sink[0].hpd=fault!=0;
        ops.sink[1].eligible=fault!=1;
        refresh(failed,fault==2?1:0,fault==3);
        CHECK(failed.phase==DirectAdmissionPhase::Uncertain && !failed.standbyPending);
        const unsigned before=probes;
        refresh(failed);
        CHECK(before==probes);
    }
    m.requestWake=1;
    Run(m,ops,now,1000,1);
    CHECK(m.BlankedMask()==2 && m.OwnedMask()==3);
    refresh(policy);
    CHECK(policy.standbyPending && !policy.Admit(7,8));
    m.requestWake=2;
    Run(m,ops,now,1000,1);
    CHECK(!m.BlankedMask() && m.OwnedMask()==3);
    refresh(policy);
    CHECK(policy.standbyPending && !policy.Admit(7,8));
    Run(m,ops,now,7000,1);
    CHECK(!m.OwnedMask() && m.heads[0].wakes==1 && m.heads[1].wakes==1);
    refresh(policy);
    CHECK(policy.Admit(7,8) && policy.generation==1 && !policy.affected);
}

static void IdleTimeoutAndInputWake()
{
    Machine m; MockOps ops; uint64_t now = 1000, seq = 7;
    m.SetTimeout(ops, 60, now);
    m.SetEnabled(ops, true, now);
    Run(m, ops, now, 59000, seq);
    CHECK(m.heads[0].state == StandbyState::Active && m.heads[1].state == StandbyState::Active);
    Run(m, ops, now, 2000, seq);
    CHECK(m.heads[0].state == StandbyState::Standby && m.heads[1].state == StandbyState::Standby);
    CHECK(ops.sink[0].power == 2 && ops.sink[1].power == 2 && ops.sink[0].paused);
    CHECK(m.BlankedMask() == 3 && m.OwnedMask() == 3 && m.idleFires == 1);
    // Staying idle does not refire.
    Run(m, ops, now, 120000, seq);
    CHECK(m.idleFires == 1 && ops.sink[0].powerWrites == 1);
    // Input wakes both; this sink dropped the link in D3, so each retrains once.
    Run(m, ops, now, 1000, ++seq);
    CHECK(ops.sink[0].power == 1 && !ops.sink[0].paused && ops.sink[0].retrains == 1);
    CHECK(m.heads[0].state == StandbyState::Confirming && m.heads[0].restored);
    CHECK(m.BlankedMask() == 0 && m.OwnedMask() == 3);
    Run(m, ops, now, 7000, seq);
    CHECK(m.heads[0].state == StandbyState::Active && m.heads[1].state == StandbyState::Active);
    CHECK(m.heads[0].wakes == 1 && m.heads[1].wakes == 1 && m.OwnedMask() == 0);
    CHECK(ops.log.find("nv-standby: head=0 wake OK") != std::string::npos);
    // The idle timer restarted on wake.
    Run(m, ops, now, 30000, seq);
    CHECK(m.heads[0].state == StandbyState::Active);
}

static void LinkKeptNeedsNoRetrain()
{
    Machine m; MockOps ops; uint64_t now = 0, seq = 1;
    ops.sink[1].keepLinkInD3 = true;
    m.requestStandby = 2;
    Run(m, ops, now, 200, seq);
    CHECK(m.heads[1].state == StandbyState::Standby && m.heads[0].state == StandbyState::Active);
    m.requestWake = 2;
    Run(m, ops, now, 7500, seq);
    CHECK(m.heads[1].state == StandbyState::Active && ops.sink[1].retrains == 0 && ops.sink[1].resumes == 1);
    CHECK(ops.log.find("link after D0 good") != std::string::npos);
}

static void InhibitHoldsIdle()
{
    Machine m; MockOps ops; uint64_t now = 0, seq = 1;
    m.SetTimeout(ops, 60, now);
    m.SetEnabled(ops, true, now);
    Run(m, ops, now, 300000, seq, true);
    CHECK(m.heads[0].state == StandbyState::Active && m.idleFires == 0);
    // Once the inhibitor goes the full timeout restarts.
    Run(m, ops, now, 59000, seq);
    CHECK(m.heads[0].state == StandbyState::Active);
    Run(m, ops, now, 2000, seq);
    CHECK(m.heads[0].state == StandbyState::Standby);
}

static void DisabledPolicyNeverSleepsButWakesOnDisable()
{
    Machine m; MockOps ops; uint64_t now = 0, seq = 1;
    m.SetTimeout(ops, 60, now);
    Run(m, ops, now, 120000, seq);
    CHECK(m.heads[0].state == StandbyState::Active);
    m.SetEnabled(ops, true, now);
    m.requestStandby = 3;
    Run(m, ops, now, 200, seq);
    CHECK(m.BlankedMask() == 3);
    m.SetEnabled(ops, false, now);
    Run(m, ops, now, 8000, seq);
    CHECK(m.heads[0].state == StandbyState::Active && m.heads[1].state == StandbyState::Active);
}

static void RetryBackoffThenSuccess()
{
    Machine m; MockOps ops; uint64_t now = 0, seq = 1;
    ops.sink[0].retrainFailures = 2;
    m.requestStandby = 1;
    Run(m, ops, now, 100, seq);
    m.requestWake = 1;
    Run(m, ops, now, 200, seq);          // try 1 fails at once
    CHECK(ops.sink[0].retrains == 1 && m.heads[0].state == StandbyState::Retrain);
    Run(m, ops, now, 400, seq);          // backoff 500 ms not yet elapsed
    CHECK(ops.sink[0].retrains == 1);
    Run(m, ops, now, 300, seq);          // try 2 fails
    CHECK(ops.sink[0].retrains == 2);
    Run(m, ops, now, 1600, seq);
    CHECK(ops.sink[0].retrains == 2);    // backoff 2 s
    Run(m, ops, now, 400, seq);
    CHECK(ops.sink[0].retrains == 3 && m.heads[0].state == StandbyState::Confirming);
    CHECK(ops.sink[0].fallbacks == 0);
}

static void ExhaustedFallsBackAndInputRetries()
{
    Machine m; MockOps ops; uint64_t now = 0, seq = 1;
    ops.sink[0].retrainFailures = 3;
    ops.sink[1].retrainFailures = 3;
    m.requestStandby = 3;
    Run(m, ops, now, 100, seq);
    m.requestWake = 3;
    Run(m, ops, now, 4000, seq);
    CHECK(m.heads[0].state == StandbyState::Failed && m.heads[1].state == StandbyState::Failed);
    CHECK(ops.sink[0].fallbacks == 1 && ops.sink[0].retrains == 3);
    CHECK(ops.log.find("ALL HEADS DARK") != std::string::npos);
    CHECK(m.OwnedMask() == 0 && m.DarkMask() == 3);
    // Input inside the gap does nothing; after it, a fresh wake succeeds.
    Run(m, ops, now, 100, ++seq);
    CHECK(ops.sink[0].retrains == 3);
    Run(m, ops, now, 5000, seq);
    Run(m, ops, now, 100, ++seq);
    Run(m, ops, now, 7500, seq);
    CHECK(m.heads[0].state == StandbyState::Active && m.heads[1].state == StandbyState::Active);
}

static void UnstableLinkRetrainsDuringConfirm()
{
    Machine m; MockOps ops; uint64_t now = 0, seq = 1;
    ops.sink[0].keepLinkInD3 = true;
    m.requestStandby = 1;
    Run(m, ops, now, 100, seq);
    ops.sink[0].dropAfterChecks = 2;     // D0 check ok, confirm 1 ok, confirm 2 drops
    m.requestWake = 1;
    Run(m, ops, now, 12000, seq);
    CHECK(ops.sink[0].retrains == 1 && ops.sink[0].pauses == 2 && m.heads[0].state == StandbyState::Active);
    CHECK(ops.log.find("link dropped during confirm") != std::string::npos);
}

static void SinkAbsentAndD0Lag()
{
    Machine m; MockOps ops; uint64_t now = 0, seq = 1;
    m.requestStandby = 3;
    Run(m, ops, now, 100, seq);
    ops.sink[0].hpd = false;
    ops.sink[1].d0Lag = 1;               // first readback still D3
    m.requestWake = 3;
    Run(m, ops, now, 9000, seq);
    CHECK(m.heads[0].state == StandbyState::Failed && ops.sink[0].fallbacks == 1);
    CHECK(m.heads[1].state == StandbyState::Active);
    CHECK(ops.log.find("sink absent") != std::string::npos);
}

static void D3FailureStaysOnAndIneligibleSkipped()
{
    Machine m; MockOps ops; uint64_t now = 0, seq = 1;
    ops.sink[0].powerFailures = 1;
    ops.sink[1].eligible = false;
    m.requestStandby = 3;
    Run(m, ops, now, 100, seq);
    CHECK(m.heads[0].state == StandbyState::Active && !ops.sink[0].paused && ops.sink[0].resumes == 1);
    CHECK(m.heads[1].state == StandbyState::Active && ops.sink[1].pauses == 0);
    CHECK(ops.log.find("D3 FAILED") != std::string::npos && ops.log.find("not eligible") != std::string::npos);
}

static void FailedHeadRecoveredByManagedPath()
{
    Machine m; MockOps ops; uint64_t now = 0, seq = 1;
    ops.sink[0].retrainFailures = 3;
    m.requestStandby = 1;
    Run(m, ops, now, 100, seq);
    m.requestWake = 1;
    Run(m, ops, now, 4000, seq);
    CHECK(m.heads[0].state == StandbyState::Failed);
    // The fallback recovery trains the link and unpauses the head.
    ops.sink[0].trained = true; ops.sink[0].paused = false;
    Run(m, ops, now, 200, seq);
    CHECK(m.heads[0].state == StandbyState::Active);
}

static void LinkGood()
{
    const uint8_t good[4] = {0x77, 0x77, 0x01, 0};
    const uint8_t noAlign[4] = {0x77, 0x77, 0x00, 0};
    const uint8_t twoLanes[4] = {0x77, 0x00, 0x81, 0};
    CHECK(StandbyLinkGood(good, 4) && !StandbyLinkGood(noAlign, 4));
    CHECK(StandbyLinkGood(twoLanes, 2) && !StandbyLinkGood(twoLanes, 4) && !StandbyLinkGood(good, 3));
}

int main()
{
    LinkGood();
    DirectPolicyAcrossStandby();
    IdleTimeoutAndInputWake();
    LinkKeptNeedsNoRetrain();
    InhibitHoldsIdle();
    DisabledPolicyNeverSleepsButWakesOnDisable();
    RetryBackoffThenSuccess();
    ExhaustedFallsBackAndInputRetries();
    UnstableLinkRetrainsDuringConfirm();
    SinkAbsentAndD0Lag();
    D3FailureStaysOnAndIneligibleSkipped();
    FailedHeadRecoveredByManagedPath();
    std::puts("test_nv_display_standby: ok");
    return 0;
}
