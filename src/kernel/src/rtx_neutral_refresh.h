#pragma once

#include <stdint.h>

namespace brook {

struct RtxNeutralFrame {
    uint64_t generation=0, owner=0, display=0, source=0, route=0;
    uint32_t head=0;
    uint64_t cleanupEpoch=0;

    bool operator==(const RtxNeutralFrame& other) const {
        return generation && generation==other.generation && owner==other.owner &&
            display==other.display && source==other.source && route==other.route && head==other.head &&
            cleanupEpoch==other.cleanupEpoch;
    }
};

struct RtxNeutralRoutes {
    uint32_t heads=0;
    uint64_t route[2]{};

    bool Valid() const {
        return heads && !(heads&~3u) && bool(heads&1)==bool(route[0]) &&
            bool(heads&2)==bool(route[1]);
    }
    bool operator==(const RtxNeutralRoutes& other) const {
        return heads==other.heads && route[0]==other.route[0] && route[1]==other.route[1];
    }
};

struct RtxNeutralAuthority {
    uint64_t service=0, captureEpoch=0;
    bool cleanup=false;
    bool operator==(const RtxNeutralAuthority& other) const {
        return service && service==other.service && captureEpoch==other.captureEpoch && cleanup==other.cleanup;
    }
};

// Serialized by the compositor frame lifetime lock. The ticket carries no
// pairing or pixel data. Window flippers prove CE and LOADV separately.
class RtxNeutralRefresh {
public:
    uint64_t Begin(uint64_t owner,uint64_t display,RtxNeutralRoutes routes,
                   RtxNeutralAuthority authority,uint64_t now)
    {
        if((next_ && now<start_) || (phase_!=Phase::None && InTime(now)))return 0;
        if(!owner || !display || !authority.service || (authority.cleanup && !authority.captureEpoch) ||
           !routes.Valid() || next_==~uint64_t{0} ||
           now>~uint64_t{0}-Lifetime)return 0;
        owner_=owner;
        display_=display;
        routes_=routes;
        authority_=authority;
        start_=now;
        ++next_;
        source_=0;
        submits_=rejected_=lastAccepted_=0;
        SetPhase(Phase::Requested);
        return next_;
    }

    uint64_t Ticket(uint64_t owner,uint64_t display,RtxNeutralAuthority authority,uint64_t now) const
    {
        return phase_!=Phase::None && Current(owner,display,now) && authority==authority_?next_:0;
    }

    uint64_t Request(uint64_t owner,uint64_t display,RtxNeutralAuthority authority,uint64_t now) const
    {
        return phase_==Phase::Requested?Ticket(owner,display,authority,now):0;
    }

    bool Submit(uint64_t owner,uint64_t display,uint64_t token,uint64_t source,
                RtxNeutralRoutes routes,RtxNeutralAuthority authority,bool full,uint64_t now)
    {
        if(!token || !source || !full || !(routes==routes_) || Request(owner,display,authority,now)!=token)
            return false;
        source_=source;
        SetPhase(Phase::Copying);
        ++submits_;
        return true;
    }

    RtxNeutralFrame Frame(unsigned head) const
    {
        if(head>=2 || !(routes_.heads&(1u<<head)) || phase_<Phase::Copying)return {};
        return {next_,owner_,display_,source_,routes_.route[head],head,
                authority_.cleanup?authority_.captureEpoch:0};
    }

    // A submission refused on any head (slot busy, backpressure, a partial
    // present) returns the ticket to Requested while it is in time, so the
    // renderer can retry the same ticket. Only a full both-head acceptance
    // reaches AwaitLoadv; Consume still proves the exact marks on every
    // scanout front, so a retry with a new source cannot borrow an older one.
    void Complete(uint32_t accepted,uint64_t now)
    {
        if(phase_!=Phase::Copying)return;
        lastAccepted_=accepted;
        if(accepted==routes_.heads && InTime(now)) {
            SetPhase(Phase::AwaitLoadv);
            return;
        }
        ++rejected_;
        source_=0;
        SetPhase(InTime(now)?Phase::Requested:Phase::None);
    }

    // An accepted neutral frame is queued but not yet proven on both fronts.
    // Ordinary desktop presents must wait so they cannot supersede it before
    // the consumer sees it latched; bounded by the ticket lifetime.
    // Lock-free hint, any thread: a ticket may be waiting for a renderer
    // submission. Only decides whether the query waits for the frame lock.
    bool MaybeRequested(uint64_t now) const { return now<__atomic_load_n(&requestedUntil_,__ATOMIC_ACQUIRE); }

    bool HoldsOrdinary(uint64_t now) const { return phase_==Phase::AwaitLoadv && InTime(now); }

    // The ticket's own consumer gives it up without consuming it (a refused
    // or closed session). Never touches a different ticket or authority.
    bool Abandon(uint64_t token,RtxNeutralAuthority authority)
    {
        if(!token || token!=next_ || phase_==Phase::None || !(authority==authority_))return false;
        SetPhase(Phase::None);
        source_=0;
        return true;
    }

    // Diagnostics only: why Ready() is false for this ticket now.
    enum class Wait : uint8_t {
        Ready, Idle, Requested, Copying, Token, Owner, Expired, Routes, Authority
    };
    Wait Why(uint64_t token,uint64_t owner,uint64_t display,RtxNeutralRoutes routes,
             RtxNeutralAuthority authority,uint64_t now) const
    {
        if(token!=next_ || !token)return Wait::Token;
        if(owner!=owner_ || display!=display_)return Wait::Owner;
        if(!InTime(now))return Wait::Expired;
        if(!(routes==routes_))return Wait::Routes;
        if(!(authority==authority_))return Wait::Authority;
        switch(phase_) {
        case Phase::None: return Wait::Idle;
        case Phase::Requested: return Wait::Requested;
        case Phase::Copying: return Wait::Copying;
        case Phase::AwaitLoadv: break;
        }
        return Wait::Ready;
    }
    uint8_t PhaseCode() const { return uint8_t(phase_); }
    uint32_t Submits() const { return submits_; }
    uint32_t Rejected() const { return rejected_; }
    uint32_t LastAccepted() const { return lastAccepted_; }
    uint64_t Start() const { return start_; }

    bool Ready(uint64_t token,uint64_t owner,uint64_t display,RtxNeutralRoutes routes,
               RtxNeutralAuthority authority,uint64_t now) const
    {
        return phase_==Phase::AwaitLoadv && token==next_ && Current(owner,display,now) &&
            routes==routes_ && authority==authority_;
    }

    // The front checker must run the commit callback synchronously while
    // holding both current scanout fronts. A rejected precheck never invokes
    // commit. Once commit is invoked, the ticket is spent even on failure.
    template<class Clock,class OnFront,class Attach>
    bool Consume(uint64_t token,uint64_t owner,uint64_t display,RtxNeutralRoutes routes,
                 RtxNeutralAuthority authority,Clock clock,OnFront onFront,Attach attach)
    {
        const uint64_t before=clock();
        if(!Ready(token,owner,display,routes,authority,before))return false;
        const RtxNeutralFrame marks[2]{Frame(0),Frame(1)};
        auto commit=[&] {
            const uint64_t after=clock();
            if(after<before || !InTime(after) || phase_!=Phase::AwaitLoadv)return false;
            SetPhase(Phase::None);
            return attach(after,start_+Lifetime);
        };
        return onFront(marks,routes.heads,commit);
    }

private:
    enum class Phase { None, Requested, Copying, AwaitLoadv };
    static constexpr uint64_t Lifetime=1500;
    bool InTime(uint64_t now) const { return now>=start_ && now-start_<Lifetime; }
    bool Current(uint64_t owner,uint64_t display,uint64_t now) const {
        return owner==owner_ && display==display_ && InTime(now);
    }

    void SetPhase(Phase phase)
    {
        phase_=phase;
        __atomic_store_n(&requestedUntil_,phase==Phase::Requested?start_+Lifetime:uint64_t{0},__ATOMIC_RELEASE);
    }

    Phase phase_=Phase::None;
    uint64_t requestedUntil_=0; // lock-free hint for the renderer's query
    RtxNeutralRoutes routes_{};
    RtxNeutralAuthority authority_{};
    uint64_t next_=0, owner_=0, display_=0, source_=0, start_=0;
    uint32_t submits_=0, rejected_=0, lastAccepted_=0;
};

} // namespace brook
