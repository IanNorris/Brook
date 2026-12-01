#pragma once
// epoll_edge.h -- edge-triggered / one-shot decision logic for epoll entries.
//
// Pure functions (no kernel dependencies) so host tests can cover them.
//
// Linux reports an EPOLLET entry when the watched file's wait queue is woken
// with a matching key after the entry was last reported; each report carries
// the file's whole current readiness. Brook models the wake-ups with
// per-object, per-direction "generation" counters that the source bumps
// whenever state changes in a way that can create readiness:
//   in  -- data or a record queued, a connection queued, peer hangup/shutdown,
//          timer expiry, error;
//   out -- buffer space freed, peer hangup/shutdown, connection established,
//          error.
// An entry remembers the (identity, in, out) it last reported. With EPOLLET it
// is reported again only if it is ready and a generation for a requested
// direction (or, for HUP/ERR, either direction) moved. A new identity (or the
// zero identity left by ADD/MOD) reports any readiness: that is the initial
// report and the "MOD re-arms" behaviour.
//
// EPOLLONESHOT disables the entry after one report (LT or ET) until MOD.
//
// Sources without generation counters (edge == false) remain level-triggered.

#include <stdint.h>

namespace brook {

namespace epoll_bits {
static constexpr uint32_t In = 0x001, Pri = 0x002, Out = 0x004, Err = 0x008, Hup = 0x010;
static constexpr uint32_t RdNorm = 0x040, RdBand = 0x080, WrNorm = 0x100, WrBand = 0x200;
static constexpr uint32_t Msg = 0x400, RdHup = 0x2000;
static constexpr uint32_t Exclusive = 1u << 28, Wakeup = 1u << 29, OneShot = 1u << 30, Edge = 1u << 31;
// Bits that select the generation counters.
static constexpr uint32_t InDirection = In | Pri | RdNorm | RdBand | Msg | RdHup;
static constexpr uint32_t OutDirection = Out | WrNorm | WrBand;
// Linux: EPOLLEXCLUSIVE may be combined only with these.
static constexpr uint32_t ExclusiveAllowed = In | Out | Err | Hup | Wakeup | Edge | Exclusive |
                                             RdNorm | RdBand | WrNorm | WrBand | Msg | RdHup | Pri;
} // namespace epoll_bits

// What a readiness source reported at one observation. Generations must be
// read before the readiness state, so that a committed snapshot can never
// claim a transition whose state it did not observe.
struct EpollSourceSnapshot {
    uint64_t identity = 0;   // non-zero: names the source object / its current incarnation
    uint64_t inGeneration = 0;
    uint64_t outGeneration = 0;
    uint32_t ready = 0;
    bool edge = false;       // generations are meaningful (ET supported)
};

// Per-entry record of the last report.
struct EpollEdgeMark {
    uint64_t identity = 0;   // zero: initial or post-MOD report pending
    uint64_t inGeneration = 0;
    uint64_t outGeneration = 0;
    bool operator==(const EpollEdgeMark& o) const {
        return identity == o.identity && inGeneration == o.inGeneration && outGeneration == o.outGeneration;
    }
    bool operator!=(const EpollEdgeMark& o) const { return !(*this == o); }
};

// Events that this entry reports now. `disabled` is the one-shot latch.
inline uint32_t EpollEdgeReport(uint32_t requested, bool disabled,
                                const EpollEdgeMark& last, const EpollSourceSnapshot& now)
{
    using namespace epoll_bits;
    if (disabled || !now.ready) return 0;
    if (!(requested & Edge) || !now.edge) return now.ready;
    if (last.identity != now.identity) return now.ready;
    const bool inMoved = last.inGeneration != now.inGeneration;
    const bool outMoved = last.outGeneration != now.outGeneration;
    const bool notified = ((requested & InDirection) && inMoved) ||
                          ((requested & OutDirection) && outMoved) ||
                          ((now.ready & (Hup | Err)) && (inMoved || outMoved));
    return notified ? now.ready : 0;
}

// Whether a report must be recorded in the entry (ET mark or one-shot latch).
inline bool EpollEdgeNeedsCommit(uint32_t requested)
{
    return (requested & (epoll_bits::Edge | epoll_bits::OneShot)) != 0;
}

// The mark to record after reporting `now`.
inline EpollEdgeMark EpollEdgeMarkFor(const EpollSourceSnapshot& now)
{
    return {now.identity, now.inGeneration, now.outGeneration};
}

// epoll_ctl flag validation (Linux 6.x). op: 1 ADD, 2 DEL, 3 MOD.
// existingEvents: the current registration's events for MOD (0 if none).
inline int EpollCtlFlagsError(int op, uint32_t events, uint32_t existingEvents)
{
    using namespace epoll_bits;
    constexpr int einval = -22;
    if (op == 2) return 0;
    if (events & Exclusive) {
        if (op == 3) return einval;                  // MOD may not set EXCLUSIVE
        if (events & ~ExclusiveAllowed) return einval; // e.g. with ONESHOT
    }
    if (op == 3 && (existingEvents & Exclusive)) return einval; // MOD of an exclusive entry
    return 0;
}

} // namespace brook
