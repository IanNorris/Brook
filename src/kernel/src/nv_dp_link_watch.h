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

    bool Sample(uint64_t now, DpLinkState observed, bool sinkUpdate)
    {
        nextSample = now + 2000;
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

struct DpReconnect {
    uint64_t edid = 0;
    uint64_t nextAttempt = 0;
    uint8_t rate = 0, lanes = 0;
    uint8_t attempts = 0, confirmed = 0;
    bool drain = false, needsRepaint = false, edidKnown = false, streamPending = false;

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

    bool CanTrain(uint64_t now, bool haveEdid, uint64_t hash) const
    {
        return lanes && (!edidKnown || !haveEdid || hash == edid) &&
               now >= nextAttempt;
    }

    bool NeedsRelink(DpLinkState state) const
    {
        return state == DpLinkState::Untrained || (streamPending && state == DpLinkState::Trained);
    }

    void Attempt(uint64_t now, uint32_t retryMs)
    {
        drain = false;
        needsRepaint = true;
        confirmed = 0;
        if (attempts != 0xff) ++attempts;
        const uint32_t delay = attempts >= 3 ? 30000 : 2000;
        nextAttempt = now + (retryMs > delay ? retryMs : delay);
    }

    void NewDisconnect()
    {
        attempts = 0;
        nextAttempt = 0;
    }

    bool Observe(bool trained)
    {
        if (!trained || streamPending) {
            confirmed = 0;
            return false;
        }
        drain = false;
        if (confirmed < 2) ++confirmed;
        if (confirmed < 2) return false;
        attempts = 0;
        nextAttempt = 0;
        const bool repaint = needsRepaint;
        needsRepaint = false;
        return repaint;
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
