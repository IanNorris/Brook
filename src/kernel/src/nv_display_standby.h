#pragma once
// RTX DisplayPort monitor standby (11 Dec). Pure, allocation-free state
// machine over an Ops interface so the host tests drive it with a mock
// AUX/DPCD sink and retrain interface; nv_disp_live.cpp supplies the kernel
// Ops and ticks it from the nv-dp-watch thread under the nv-aux lock.
//
// Standby is DPCD sink power (0x600 = 2, D3), never unplug/hotplug: the head,
// SOR, link configuration and RM route state stay as they are; only Glass
// presents to the head are held (last frame kept). Wake writes 0x600 = 1 (D0),
// waits for the sink to read back D0, checks lane status (0x202-0x204), and
// resumes with a full repaint when the link survived. Otherwise it retrains
// (Ops::Retrain: native in-place training, then RM) with bounded backoff, then
// confirms the link for several seconds (sinks finishing their wake often
// re-request training), and finally falls back to nv-dp-watch's managed
// recovery (Ops::Fallback). Every step logs a stable "nv-standby:" line.
#include <stdint.h>

namespace brook::nvdisp {

enum class StandbyState : uint8_t { Active, Standby, Waking, Checking, Retrain, Confirming, Failed };
inline const char* StandbyStateName(StandbyState s)
{
    switch (s) {
    case StandbyState::Active: return "active";
    case StandbyState::Standby: return "standby";
    case StandbyState::Waking: return "waking";
    case StandbyState::Checking: return "checking";
    case StandbyState::Retrain: return "retrain";
    case StandbyState::Confirming: return "confirming";
    case StandbyState::Failed: return "failed";
    }
    return "unknown";
}

// DPCD 0x202-0x204: CR, EQ and symbol lock on every used lane, and
// interlane alignment.
inline bool StandbyLinkGood(const uint8_t* status, unsigned lanes)
{
    if (lanes != 1 && lanes != 2 && lanes != 4) return false;
    if (!(status[2] & 1)) return false;
    for (unsigned lane = 0; lane < lanes; ++lane)
        if (((status[lane / 2] >> (4 * (lane % 2))) & 7) != 7) return false;
    return true;
}

struct StandbyIdle {
    uint64_t lastInput = 0, lastActivityMs = 0;
    uint32_t timeoutSeconds = 0;
    bool initialized = false, fired = false;
    // True when input arrived since the last call.
    bool Observe(uint64_t now, uint64_t sequence)
    {
        const bool changed = initialized && sequence != lastInput;
        if (!initialized || changed || now < lastActivityMs) { lastActivityMs = now; fired = false; }
        initialized = true;
        lastInput = sequence;
        return changed;
    }
    void Reset(uint64_t now) { lastActivityMs = now; fired = false; }
    // An inhibitor (fullscreen game, video) counts as continuous activity.
    void Hold(uint64_t now) { if (initialized && now >= lastActivityMs) { lastActivityMs = now; fired = false; } }
    bool Expired(uint64_t now) const
    {
        return initialized && timeoutSeconds && !fired && now >= lastActivityMs &&
               now - lastActivityMs >= uint64_t(timeoutSeconds) * 1000;
    }
};

struct StandbyHead {
    StandbyState state = StandbyState::Active;
    uint64_t nextAt = 0, standbyAt = 0, wokeAt = 0, nextWakeTry = 0;
    uint8_t tries = 0, confirmStage = 0;
    int powerRc = 0;            // last DPCD 0x600 write
    uint8_t powerValue = 0;     // value written
    uint8_t powerRead = 0;      // readback
    int linkRc = -1;            // last 0x202-0x205 read
    uint8_t link[4]{};
    int retrainRc = 0;
    const char* retrainTier = "";
    const char* reason = "";
    bool restored = false;      // the last wake resumed presents
    bool injectedHpd = false;
    uint32_t standbys = 0, wakes = 0, wakeFails = 0, retrains = 0, retrainOk = 0, fallbacks = 0;
};

// Ops:
//   bool Eligible(unsigned head)       live, attached, trained, HPD high, not held by another owner
//   bool SinkPresent(unsigned head)    HPD
//   void Pause(unsigned head)          hold the last frame, no Glass flips to the head
//   void Resume(unsigned head)         resume flips with a full repaint
//   int  Power(unsigned head, uint8_t value, uint8_t& readback)   DPCD 0x600 write + sink-ready readback
//   int  Link(unsigned head, uint8_t (&status)[4], unsigned& lanes)  DPCD 0x202-0x205
//   int  Retrain(unsigned head, const char*& tier)   0 = trained
//   void Fallback(unsigned head)       hand to managed recovery / re-modeset
//   void Log(const char* format, ...)
template<typename Ops> struct DisplayStandby {
    static constexpr unsigned kHeads = 2;
    static constexpr uint8_t kTries = 3;
    static constexpr uint32_t kBackoffMs[kTries] = {0, 500, 2000};
    static constexpr uint32_t kSettleMs = 50;              // after D0, before the first link check
    static constexpr uint32_t kConfirmMs[3] = {1000, 3000, 6000};
    static constexpr uint32_t kFailedWakeGapMs = 5000;     // input re-arms a failed head at most this often

    StandbyHead heads[kHeads]{};
    StandbyIdle idle{};
    bool enabled = false;
    uint32_t requestStandby = 0, requestWake = 0;
    uint32_t idleFires = 0, inputWakes = 0;

    // Owned heads are excluded from nv-dp-watch sampling and recovery.
    bool Owns(unsigned h) const
    {
        const auto s = heads[h].state;
        return s != StandbyState::Active && s != StandbyState::Failed;
    }
    // Blanked heads take no presents (Glass treats them as unavailable).
    bool Blanked(unsigned h) const
    {
        const auto s = heads[h].state;
        return s == StandbyState::Standby || s == StandbyState::Waking ||
               s == StandbyState::Checking || s == StandbyState::Retrain;
    }
    uint32_t OwnedMask() const { uint32_t m = 0; for (unsigned h = 0; h < kHeads; ++h) if (Owns(h)) m |= 1u << h; return m; }
    uint32_t BlankedMask() const { uint32_t m = 0; for (unsigned h = 0; h < kHeads; ++h) if (Blanked(h)) m |= 1u << h; return m; }
    uint32_t DarkMask() const
    {
        uint32_t m = 0;
        for (unsigned h = 0; h < kHeads; ++h)
            if (Blanked(h) || heads[h].state == StandbyState::Failed) m |= 1u << h;
        return m;
    }

    void SetEnabled(Ops& ops, bool on, uint64_t now)
    {
        if (on == enabled) return;
        enabled = on;
        idle.Reset(now);
        ops.Log("nv-standby: policy %s timeout_s=%u\n", on ? "on" : "off", idle.timeoutSeconds);
        if (!on) requestWake |= (1u << kHeads) - 1;
    }
    void SetTimeout(Ops& ops, uint32_t seconds, uint64_t now)
    {
        idle.timeoutSeconds = seconds;
        idle.Reset(now);
        ops.Log("nv-standby: policy timeout_s=%u enabled=%u\n", seconds, unsigned(enabled));
    }

    void Tick(Ops& ops, uint64_t now, uint64_t inputSequence, bool inhibited)
    {
        if (idle.Observe(now, inputSequence)) {
            // Input always triggers a wake attempt on every dark head.
            uint32_t mask = 0;
            for (unsigned h = 0; h < kHeads; ++h)
                if (heads[h].state == StandbyState::Standby ||
                    (heads[h].state == StandbyState::Failed && now >= heads[h].nextWakeTry)) mask |= 1u << h;
            if (mask) {
                ++inputWakes;
                ops.Log("nv-standby: input wake heads=%x\n", mask);
                requestWake |= mask;
            }
        } else if (inhibited) idle.Hold(now);
        if (enabled && idle.Expired(now)) {
            idle.fired = true;
            uint32_t mask = 0;
            for (unsigned h = 0; h < kHeads; ++h)
                if (heads[h].state == StandbyState::Active && ops.Eligible(h)) mask |= 1u << h;
            ++idleFires;
            ops.Log("nv-standby: idle timeout %us heads=%x\n", idle.timeoutSeconds, mask);
            requestStandby |= mask;
        }
        for (unsigned h = 0; h < kHeads; ++h) Step(ops, h, now);
    }

    void Step(Ops& ops, unsigned h, uint64_t now)
    {
        auto& s = heads[h];
        const uint32_t bit = 1u << h;
        switch (s.state) {
        case StandbyState::Active:
            requestWake &= ~bit;
            if (!(requestStandby & bit)) return;
            requestStandby &= ~bit;
            Enter(ops, h, now);
            return;
        case StandbyState::Standby:
            requestStandby &= ~bit;
            if (!(requestWake & bit)) return;
            requestWake &= ~bit;
            s.state = StandbyState::Waking;
            s.tries = 0;
            s.nextAt = now;
            s.restored = false;
            ops.Log("nv-standby: head=%u wake start (standby %lums)\n", h, (unsigned long)(now - s.standbyAt));
            Wake(ops, h, now);
            return;
        case StandbyState::Waking:
            if (now >= s.nextAt) Wake(ops, h, now);
            return;
        case StandbyState::Checking:
            if (now >= s.nextAt) Check(ops, h, now);
            return;
        case StandbyState::Retrain:
            if (now >= s.nextAt) Train(ops, h, now);
            return;
        case StandbyState::Confirming:
            requestWake &= ~bit;
            if (now >= s.nextAt) Confirm(ops, h, now);
            return;
        case StandbyState::Failed:
            requestStandby &= ~bit;
            if ((requestWake & bit) && now >= s.nextWakeTry) {
                requestWake &= ~bit;
                s.nextWakeTry = now + kFailedWakeGapMs;
                s.state = StandbyState::Waking;
                s.tries = 0;
                s.nextAt = now;
                ops.Pause(h);
                ops.Log("nv-standby: head=%u wake retry after failure\n", h);
                Wake(ops, h, now);
            } else if (!(requestWake & bit) && ops.Eligible(h)) {
                // Managed recovery brought the head back.
                s.state = StandbyState::Active;
                s.restored = true;
                idle.Reset(now);
                ops.Log("nv-standby: head=%u recovered by managed recovery; active\n", h);
            }
            return;
        }
    }

    void Enter(Ops& ops, unsigned h, uint64_t now)
    {
        auto& s = heads[h];
        if (!ops.Eligible(h)) {
            ops.Log("nv-standby: head=%u standby skipped: head not eligible (not live, untrained or held)\n", h);
            return;
        }
        ops.Pause(h);
        s.powerValue = 2;
        s.powerRead = 0;
        s.powerRc = ops.Power(h, 2, s.powerRead);
        if (s.powerRc) {
            ops.Resume(h);
            s.reason = "D3 write failed";
            ops.Log("nv-standby: head=%u D3 FAILED rc=%d; staying on\n", h, s.powerRc);
            idle.Reset(now);
            return;
        }
        s.state = StandbyState::Standby;
        s.standbyAt = now;
        s.reason = "";
        ++s.standbys;
        ops.Log("nv-standby: head=%u standby: DPCD 600<-2 rc=0 readback=%u; presents held\n", h, s.powerRead);
    }

    void Wake(Ops& ops, unsigned h, uint64_t now)
    {
        auto& s = heads[h];
        if (!ops.SinkPresent(h)) {
            s.reason = "sink absent (HPD low)";
            Fail(ops, h, now);
            return;
        }
        s.powerValue = 1;
        s.powerRead = 0;
        s.powerRc = ops.Power(h, 1, s.powerRead);
        ops.Log("nv-standby: head=%u D0 rc=%d readback=%u\n", h, s.powerRc, s.powerRead);
        if (s.powerRc || s.powerRead != 1) {
            if (++s.tries >= kTries) {
                s.reason = "sink did not return to D0";
                Fail(ops, h, now);
                return;
            }
            s.nextAt = now + kBackoffMs[s.tries];
            return;
        }
        s.tries = 0;
        s.state = StandbyState::Checking;
        s.nextAt = now + kSettleMs;
    }

    bool ReadLink(Ops& ops, unsigned h)
    {
        auto& s = heads[h];
        unsigned lanes = 0;
        s.linkRc = ops.Link(h, s.link, lanes);
        return !s.linkRc && StandbyLinkGood(s.link, lanes);
    }

    void Check(Ops& ops, unsigned h, uint64_t now)
    {
        auto& s = heads[h];
        const bool good = ReadLink(ops, h);
        ops.Log("nv-standby: head=%u link after D0 %s rc=%d dpcd=%02x%02x%02x%02x\n", h, good ? "good" : "LOST",
                s.linkRc, s.link[0], s.link[1], s.link[2], s.link[3]);
        if (good) { Resumed(ops, h, now, "link kept"); return; }
        s.state = StandbyState::Retrain;
        s.nextAt = now;
        Train(ops, h, now);
    }

    void Train(Ops& ops, unsigned h, uint64_t now)
    {
        auto& s = heads[h];
        if (!ops.SinkPresent(h)) {
            s.reason = "sink absent (HPD low)";
            Fail(ops, h, now);
            return;
        }
        ++s.retrains;
        s.retrainTier = "";
        s.retrainRc = ops.Retrain(h, s.retrainTier);
        const bool good = !s.retrainRc && ReadLink(ops, h);
        ops.Log("nv-standby: head=%u retrain try=%u tier=%s rc=%d result=%s dpcd=%02x%02x%02x%02x\n", h,
                unsigned(s.tries) + 1, s.retrainTier, s.retrainRc, good ? "ok" : "FAILED",
                s.link[0], s.link[1], s.link[2], s.link[3]);
        if (good) {
            ++s.retrainOk;
            Resumed(ops, h, now, "retrained");
            return;
        }
        if (++s.tries >= kTries) {
            s.reason = "retrain budget exhausted";
            Fail(ops, h, now);
            return;
        }
        s.nextAt = now + kBackoffMs[s.tries];
    }

    void Resumed(Ops& ops, unsigned h, uint64_t now, const char* how)
    {
        auto& s = heads[h];
        ops.Resume(h);
        s.state = StandbyState::Confirming;
        s.confirmStage = 0;
        s.nextAt = now + kConfirmMs[0];
        s.wokeAt = now;
        s.restored = true;
        ops.Log("nv-standby: head=%u stream restored (%s); presents resumed, full repaint; confirming\n", h, how);
    }

    void Confirm(Ops& ops, unsigned h, uint64_t now)
    {
        auto& s = heads[h];
        if (ReadLink(ops, h)) {
            if (++s.confirmStage < 3) { s.nextAt = s.wokeAt + kConfirmMs[s.confirmStage]; return; }
            s.state = StandbyState::Active;
            s.reason = "";
            ++s.wakes;
            idle.Reset(now);
            ops.Log("nv-standby: head=%u wake OK: link stable %ums after resume (retrains=%u)\n", h,
                    kConfirmMs[2], s.retrains);
            return;
        }
        ops.Log("nv-standby: head=%u link dropped during confirm stage=%u rc=%d dpcd=%02x%02x%02x%02x\n", h,
                unsigned(s.confirmStage), s.linkRc, s.link[0], s.link[1], s.link[2], s.link[3]);
        ops.Pause(h);
        s.restored = false;
        if (s.tries + 1 >= kTries) {
            s.reason = "link unstable after retrain";
            Fail(ops, h, now);
            return;
        }
        ++s.tries;
        s.state = StandbyState::Retrain;
        s.nextAt = now + kBackoffMs[s.tries];
    }

    void Fail(Ops& ops, unsigned h, uint64_t now)
    {
        auto& s = heads[h];
        ++s.wakeFails;
        ++s.fallbacks;
        s.restored = false;
        s.state = StandbyState::Failed;
        s.nextWakeTry = now + kFailedWakeGapMs;
        ops.Log("nv-standby: head=%u wake FAILED (%s); fallback: managed recovery / re-modeset\n", h, s.reason);
        ops.Fallback(h);
        const uint32_t dark = DarkMask();
        ops.Log("nv-standby: WARNING head=%u dark; dark_heads=%x%s\n", h, dark,
                dark == (1u << kHeads) - 1 ? " (ALL HEADS DARK; input retries every 5 s)" : "");
    }
};

} // namespace brook::nvdisp
