#pragma once
#include <stdint.h>
#include "nv_dp_source_pattern.h"

namespace brook::nvdisp {

enum class DpLinkState : uint8_t { Idle, RouteMismatch, Disconnected, Unreadable, Untrained, Trained };

inline bool DpLinkTrained(const uint8_t (&status)[6], unsigned lanes)
{
    if (lanes != 1 && lanes != 2 && lanes != 4) return false;
    if (!(status[2] & 1)) return false;
    for (unsigned lane = 0; lane < lanes; ++lane)
        if (((status[lane / 2] >> (4 * (lane % 2))) & 7) != 7) return false;
    return true;
}

// A live recovery may only operate on the committed, drained head. The
// caller rechecks this gate after AUX, before any source write, and after
// bounded sequencer waits.
inline bool DpLiveRecoveryCurrent(bool active, bool attached, bool hpd, bool held,
                                  bool drained, bool isolatedSor, uint64_t epoch,
                                  uint64_t expectedEpoch)
{
    return active && attached && hpd && !held && drained && isolatedSor && epoch == expectedEpoch;
}

inline bool DpReceiverSupportsLiveSst(const uint8_t (&caps)[16], uint8_t rate,
                                      uint8_t lanes, bool enhancedFraming)
{
    return caps[0] >= 0x11 && caps[1] >= rate &&
           (caps[2] & 0x1f) >= lanes && (!enhancedFraming || (caps[2] & 0x80)) &&
           !(caps[0x0d] & 1u); // No eDP alternate scrambler reset.
}

struct DpLiveSource {
    uint32_t clock = 0, control = 0, sorPower = 0, sorState = 0;
    uint32_t lanePower = 0, laneSequence = 0, pattern = 0;

    bool Matches(uint8_t rate, uint8_t lanes, bool enhancedFraming) const
    {
        if (lanes != 1 && lanes != 2 && lanes != 4) return false;
        return ((clock >> 18) & 0x1f) == rate &&
               (control & 0xf4001u) == (((1u << lanes) - 1) << 16 |
                                       (enhancedFraming ? 0x4000u : 0u) | 1u);
    }

    bool Ready(uint8_t rate, uint8_t lanes, bool enhancedFraming) const
    {
        return Matches(rate, lanes, enhancedFraming) && (sorPower & 1) &&
               !(sorPower & 0x80000000u) && !(sorState & 0x10000000u) &&
               !(laneSequence & 0x80000000u) && (lanePower & 0xf) == (1u << lanes) - 1;
    }

    bool VideoReady(uint8_t rate, uint8_t lanes, bool enhancedFraming) const
    {
        return Ready(rate, lanes, enhancedFraming) &&
               DpSourcePatternIs(pattern, DpSourcePatternVideo, lanes);
    }
};

enum class DpLiveSourceResult { Ready, Restored, Stale, ConfigMismatch, Busy, PowerTimeout, LaneTimeout };

inline const char* DpLiveSourceResultName(DpLiveSourceResult result)
{
    switch (result) {
    case DpLiveSourceResult::Ready: return "ready";
    case DpLiveSourceResult::Restored: return "power-restored";
    case DpLiveSourceResult::Stale: return "stale-route";
    case DpLiveSourceResult::ConfigMismatch: return "config-mismatch";
    case DpLiveSourceResult::Busy: return "sequencer-busy";
    case DpLiveSourceResult::PowerTimeout: return "sor-power-timeout";
    case DpLiveSourceResult::LaneTimeout: return "lane-power-timeout";
    }
    return "unknown";
}

template<typename Io>
DpLiveSource ReadDpLiveSource(Io& io, uint8_t sor, uint8_t link)
{
    const uint32_t offset = sor * 0x800;
    const uint32_t linkOffset = offset + (link == 2 ? 0x80 : 0);
    return {io.rd(0x612300 + offset), io.rd(0x61c10c + linkOffset),
            io.rd(0x61c004 + offset), io.rd(0x61c030 + offset),
            io.rd(0x61c130 + linkOffset), io.rd(0x61c034 + offset),
            io.rd(DpSourcePatternRegister(sor, link))};
}

// These are the normal-PU and lane power operations from AddSorPower and
// AddDpLinks. Never replay a clock/modeset, disable an existing link or touch
// the board's shared pad-calibration registers from the live recovery path.
template<typename Io, typename Current>
DpLiveSourceResult PrepareDpLiveSource(Io& io, Current current, uint8_t sor,
                                      uint8_t link, uint8_t rate, uint8_t lanes,
                                      bool ef)
{
    const uint32_t offset = sor * 0x800;
    const uint32_t linkOffset = offset + (link == 2 ? 0x80 : 0);
    const uint32_t sorPower = 0x61c004 + offset;
    const uint32_t sorState = 0x61c030 + offset;
    const uint32_t lanePower = 0x61c130 + linkOffset;
    const uint32_t laneSequence = 0x61c034 + offset;
    constexpr uint32_t request = 0x80000000u, sorBusy = 0x10000000u;
    const auto waitClear = [&](uint32_t reg, uint32_t mask) {
        for (unsigned i = 0; i < 20; ++i) {
            if (!current()) return false;
            if (!(io.rd(reg) & mask)) return true;
            io.udelay(50);
        }
        return false;
    };
    if (!current()) return DpLiveSourceResult::Stale;
    auto source = ReadDpLiveSource(io, sor, link);
    if (!source.Matches(rate, lanes, ef)) return DpLiveSourceResult::ConfigMismatch;
    if (source.sorPower & request || source.sorState & sorBusy || source.laneSequence & request)
        return DpLiveSourceResult::Busy;
    const uint32_t mask = (1u << lanes) - 1;
    bool restored = false;
    if (!(source.sorPower & 1)) {
        if (!current()) return DpLiveSourceResult::Stale;
        io.wr(sorPower, source.sorPower | request | 1);
        if (!waitClear(sorPower, request) || !waitClear(sorState, sorBusy) ||
            !(io.rd(sorPower) & 1))
            return current() ? DpLiveSourceResult::PowerTimeout : DpLiveSourceResult::Stale;
        restored = true;
    }
    source = ReadDpLiveSource(io, sor, link);
    if (!source.Matches(rate, lanes, ef)) return DpLiveSourceResult::ConfigMismatch;
    if ((source.lanePower & 0xf) != mask || restored) {
        if (!current()) return DpLiveSourceResult::Stale;
        if (source.laneSequence & request) return DpLiveSourceResult::Busy;
        io.wr(lanePower, (source.lanePower & ~0xfu) | mask);
        io.wr(laneSequence, source.laneSequence | request);
        if (!waitClear(laneSequence, request) || (io.rd(lanePower) & 0xf) != mask)
            return current() ? DpLiveSourceResult::LaneTimeout : DpLiveSourceResult::Stale;
        restored = true;
    }
    if (!current()) return DpLiveSourceResult::Stale;
    source = ReadDpLiveSource(io, sor, link);
    if (!source.Matches(rate, lanes, ef)) return DpLiveSourceResult::ConfigMismatch;
    if (!source.Ready(rate, lanes, ef)) return DpLiveSourceResult::Busy;
    return restored ? DpLiveSourceResult::Restored : DpLiveSourceResult::Ready;
}

struct DpLinkWatch {
    DpLinkState state = DpLinkState::Idle;
    uint32_t transitions = 0;
    uint32_t losses = 0;
    uint32_t reconnects = 0;
    uint32_t sinkUpdates = 0;
    uint32_t edidChanges = 0;
    uint64_t nextSample = 0;
    bool lastUpdate = false;
    bool needEdid = false;
    bool edidValid = false;
    uint64_t edidHash = 0;
    uint8_t unreadableSamples = 0;

    bool BlocksPresent() const
    {
        return state == DpLinkState::RouteMismatch || state == DpLinkState::Disconnected ||
               state == DpLinkState::Untrained || unreadableSamples >= 2;
    }

    bool Sample(uint64_t now, DpLinkState observed, bool sinkUpdate)
    {
        // One AUX timeout is common during a monitor switch. Resample
        // promptly before excluding a route whose sink still asserts HPD.
        if (observed != DpLinkState::Unreadable) unreadableSamples = 0;
        else if (unreadableSamples < 2) ++unreadableSamples;
        nextSample = now + (unreadableSamples == 1 ? 100 : 2000);
        if (sinkUpdate && !lastUpdate) {
            ++sinkUpdates;
            needEdid = true;
        }
        lastUpdate = sinkUpdate;
        if (state == observed) return false;
        if (state == DpLinkState::Trained && observed != DpLinkState::Idle) ++losses;
        if (observed == DpLinkState::Trained) {
            if (state != DpLinkState::Idle) ++reconnects;
            needEdid = true;
        }
        if ((state == DpLinkState::Disconnected || state == DpLinkState::Idle) &&
            (observed == DpLinkState::Untrained || observed == DpLinkState::Unreadable))
            needEdid = true;
        state = observed;
        ++transitions;
        return true;
    }

    bool Edid(uint64_t hash)
    {
        const bool changed = edidValid && hash != edidHash;
        edidValid = true;
        edidHash = hash;
        needEdid = false;
        if (changed) ++edidChanges;
        return changed;
    }
};

// An unbound connector has no link training state to restore. Probe it without
// touching scanout, then let the normal bring-up qualify the mode and route.
struct DpReadmission {
    static constexpr uint64_t SampleMs = 2000;
    static constexpr uint64_t RetryMs = 10000;
    uint64_t nextSample = 0, nextAttempt = 0, nextLog = 0;

    bool Sample(uint64_t now, bool event)
    {
        if (!event && now < nextSample) return false;
        nextSample = now + SampleMs;
        return true;
    }
    bool Try(uint64_t now, bool hpd)
    {
        if (!hpd || now < nextAttempt) return false;
        nextAttempt = now + RetryMs;
        return true;
    }
    bool Log(uint64_t now)
    {
        if (now < nextLog) return false;
        nextLog = now + RetryMs;
        return true;
    }
};

struct DpRecoveryTrace {
    static constexpr unsigned MaxRequests = 12, MaxFramesPerHead = 4;
    bool enabled = false;
    unsigned generation = 0, requests = 0;
    struct Head {
        uint64_t minFlip = 0, nextRequest = 0;
        unsigned frames = 0;
        bool waiting = false;
    } heads[2]{};

    void Enable(bool on)
    {
        if (on && !enabled) {
            ++generation;
            requests = 0;
            for (auto& head : heads) head = {};
        }
        enabled = on;
    }
    unsigned Request(unsigned head, uint64_t now)
    {
        if (!enabled || head >= 2 || requests >= MaxRequests || now < heads[head].nextRequest) return 0;
        heads[head].nextRequest = now + 250;
        return ++requests;
    }
    void AwaitFrame(unsigned head, uint64_t flip)
    {
        if (!enabled || head >= 2 || heads[head].frames >= MaxFramesPerHead) return;
        heads[head].minFlip = flip;
        heads[head].waiting = true;
    }
    bool FreshFrame(unsigned head, uint64_t flip, bool ready)
    {
        if (!enabled || head >= 2 || !ready) return false;
        auto& frame = heads[head];
        if (!frame.waiting || flip <= frame.minFlip) return false;
        frame.waiting = false;
        ++frame.frames;
        return true;
    }
};

struct DpReconnect {
    static constexpr uint8_t MaxAttempts = 4;
    uint64_t edid = 0;
    uint64_t nextAttempt = 0, rmRetryUntil = 0, firstConfirmation = 0;
    uint8_t rate = 0, lanes = 0;
    uint8_t attempts = 0, confirmed = 0;
    bool paused = false, manualPending = false, edidKnown = false, streamPending = false;
    bool plugPending = false, injectedPending = false;

    void Remember(uint8_t linkRate, uint8_t linkLanes)
    {
        if (lanes) return;
        rate = linkRate;
        lanes = linkLanes;
    }

    void RememberEdid(uint64_t hash)
    {
        if (edidKnown) return;
        edid = hash;
        edidKnown = true;
    }

    bool SinkMatches(bool haveEdid, uint64_t hash) const
    {
        return !edidKnown || !haveEdid || hash == edid;
    }

    bool Exhausted() const { return attempts >= MaxAttempts; }

    bool CanTrain(uint64_t now, bool haveEdid, uint64_t hash) const
    {
        return lanes && SinkMatches(haveEdid, hash) &&
               (manualPending || !Exhausted()) && now >= nextAttempt && now >= rmRetryUntil;
    }

    bool NeedsRelink(DpLinkState state) const
    {
        return state == DpLinkState::Untrained || state == DpLinkState::Unreadable ||
               (state == DpLinkState::Trained && (streamPending || manualPending || (injectedPending && !confirmed)));
    }

    void Pause()
    {
        confirmed = 0;
        paused = true;
    }

    void Rearm(uint64_t now)
    {
        attempts = 0;
        nextAttempt = now;
        plugPending = false;
    }

    void ObservePlug(uint64_t now, bool matchingPlug)
    {
        if (!Exhausted()) return;
        plugPending |= matchingPlug;
        if (plugPending && now >= nextAttempt) Rearm(now);
    }

    void RequestManual(uint64_t now)
    {
        if (!manualPending) Rearm(now);
        manualPending = true;
        Pause();
    }

    // Record synthetic stream loss without modifying sink observations.
    // A repeated injection while recovery is pending keeps its retry budget.
    void InjectedUnlink(uint64_t now)
    {
        if (!injectedPending) Rearm(now);
        injectedPending = true;
        Pause();
    }

    void Attempt(uint64_t now, uint32_t retryMs)
    {
        manualPending = false;
        Pause();
        if (!Exhausted()) ++attempts;
        const uint32_t delays[MaxAttempts] = {2000, 10000, 30000, 60000};
        nextAttempt = now + delays[attempts - 1];
        rmRetryUntil = now + retryMs;
    }

    void RestoreOutcome(bool restored, bool mayHaveChangedStream)
    {
        // Failed discovery cannot create repair debt on a native stream:
        // no training or stream-config request was sent.
        streamPending = !restored && (streamPending || mayHaveChangedStream);
        if (restored) injectedPending = false;
    }

    bool Observe(uint64_t now, bool trained)
    {
        if (!trained || streamPending || manualPending) {
            confirmed = 0;
            return false;
        }
        if (!paused) return false;
        if (!confirmed) {
            confirmed = 1;
            firstConfirmation = now;
            return false;
        }
        if (now - firstConfirmation < 2000) return false;
        confirmed = 2;
        paused = false;
        injectedPending = false; // Also allow an independently confirmed video-mode return.
        Rearm(0);
        rmRetryUntil = 0;
        return true;
    }
};

inline bool DpEdidBlockValid(const uint8_t* data, bool base)
{
    if (base) {
        if (data[0] || data[7]) return false;
        for (unsigned i = 1; i < 7; ++i)
            if (data[i] != 0xff) return false;
    }
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; ++i) sum += data[i];
    return sum == 0;
}

} // namespace brook::nvdisp
