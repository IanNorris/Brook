#pragma once
#include <stdint.h>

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
    bool plugPending = false;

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
               (state == DpLinkState::Trained && (streamPending || manualPending));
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
