#include <assert.h>
#include <errno.h>
#include "wait_stats.h"
#include "debug_bridge_ro_policy.h"

namespace brook {

static WaitStatsSnapshot state;
static WaitStatsIdentity identity;
static unsigned begins = 0;
bool g_waitStatsActive = false;

uint64_t WaitStatsBegin()
{
    ++begins;
    return state.enabled && state.filter.Matches(identity) ? state.generation : 0;
}

void WaitStatsEnd(uint64_t generation, WaitFamily family, WaitBucket bucket, WaitOutcome outcome)
{
    WaitStatsCount(state, generation, family, bucket, outcome);
}

} // namespace brook

using namespace brook;

static uint64_t& Count(WaitFamily family, WaitBucket bucket, WaitOutcome outcome)
{
    return state.count[static_cast<unsigned>(family)][static_cast<unsigned>(bucket)]
                      [static_cast<unsigned>(outcome)];
}

int main()
{
    assert(WaitRequestedBucket(0) == WaitBucket::Zero);
    assert(WaitRequestedBucket(1) == WaitBucket::Under100Us);
    assert(WaitRequestedBucket(99999) == WaitBucket::Under100Us);
    assert(WaitRequestedBucket(100000) == WaitBucket::Under500Us);
    assert(WaitRequestedBucket(500000) == WaitBucket::Under1Ms);
    assert(WaitRequestedBucket(1000000) == WaitBucket::Under2Ms);
    assert(WaitRequestedBucket(2000000) == WaitBucket::Under10Ms);
    assert(WaitRequestedBucket(10000000) == WaitBucket::Under100Ms);
    assert(WaitRequestedBucket(100000000) == WaitBucket::Long);

    WaitStatsCall disabled(WaitFamily::Sleep);
    assert(disabled.Finish(0) == 0 && begins == 0);
    assert(WaitStatsAdvance(state));
    state.enabled = g_waitStatsActive = true;

    WaitStatsCall clockRelative(WaitFamily::Sleep);
    // The shared uninstrumented nanosleep body can set the bucket. Only the
    // actual syscall entry calls Finish, even when subdividing its wait.
    clockRelative.Relative(100000);
    assert(clockRelative.Finish(0) == 0);
    assert(clockRelative.Finish(0) == 0);
    assert(Count(WaitFamily::Sleep, WaitBucket::Under500Us, WaitOutcome::Expired) == 1);

    WaitStatsCall expired(WaitFamily::Futex);
    expired.Absolute(20, 21);
    assert(expired.Finish(-ETIMEDOUT) == -ETIMEDOUT);
    assert(Count(WaitFamily::Futex, WaitBucket::Zero, WaitOutcome::Expired) == 1);

    WaitStatsCall waking(WaitFamily::Poll);
    waking.Indefinite();
    assert(waking.Finish(4) == 4);
    assert(Count(WaitFamily::Poll, WaitBucket::Indefinite, WaitOutcome::Woken) == 1);

    WaitStatsCall interrupted(WaitFamily::Epoll);
    interrupted.Milliseconds(-1);
    assert(interrupted.Finish(-EINTR) == -EINTR);
    assert(Count(WaitFamily::Epoll, WaitBucket::Indefinite, WaitOutcome::Interrupted) == 1);
    assert(WaitResult(WaitFamily::Futex, -512) == WaitOutcome::Interrupted);
    assert(WaitResult(WaitFamily::Futex, -EAGAIN) == WaitOutcome::Immediate);
    assert(WaitResult(WaitFamily::Futex, 0, true) == WaitOutcome::Immediate);

    WaitStatsCall invalid(WaitFamily::Poll);
    assert(invalid.Finish(-EINVAL) == -EINVAL);
    assert(Count(WaitFamily::Poll, WaitBucket::Unknown, WaitOutcome::Error) == 1);

    const unsigned before = begins;
    WaitStatsCall futexWakeOperation(WaitFamily::Futex, false);
    assert(futexWakeOperation.Finish(1) == 1 && begins == before);

    state.filter = {WaitScope::Process, 12, 100};
    identity = {13, 12, 101, 100};
    WaitStatsCall matchingSibling(WaitFamily::Futex);
    matchingSibling.Indefinite();
    matchingSibling.Finish(0);
    identity.groupIncarnation = 200; // same numeric IDs after process reuse
    WaitStatsCall recycledProcess(WaitFamily::Futex);
    recycledProcess.Indefinite();
    recycledProcess.Finish(0);
    assert(Count(WaitFamily::Futex, WaitBucket::Indefinite, WaitOutcome::Woken) == 1);

    state.filter = {WaitScope::Thread, 13, 101};
    assert(state.filter.Matches(identity));
    ++identity.incarnation;
    assert(!state.filter.Matches(identity));
    --identity.incarnation;

    WaitStatsCall stale(WaitFamily::Sleep);
    stale.Relative(500000);
    assert(WaitStatsAdvance(state));
    stale.Finish(0);
    assert(Count(WaitFamily::Sleep, WaitBucket::Under1Ms, WaitOutcome::Expired) == 0);

    auto& counter = Count(WaitFamily::Futex, WaitBucket::Zero, WaitOutcome::Expired);
    counter = ~uint64_t{0} - 1;
    WaitStatsCount(state, state.generation, WaitFamily::Futex, WaitBucket::Zero, WaitOutcome::Expired);
    assert(counter == ~uint64_t{0} && !state.saturated);
    WaitStatsCount(state, state.generation, WaitFamily::Futex, WaitBucket::Zero, WaitOutcome::Expired);
    assert(counter == ~uint64_t{0} && state.saturated);
    state.generation = ~uint64_t{0};
    assert(!WaitStatsAdvance(state) && !state.enabled);

    assert(DebugRoClassify("wait-stats status") == DebugRoKind::Inspect);
    assert(DebugRoClassify("wait-stats reset") == DebugRoKind::Denied);
    assert(DebugRoClassify("wait-stats on pid 12") == DebugRoKind::Denied);
    assert(DebugRoClassify("wait-stats off") == DebugRoKind::Denied);
    assert(DebugRoClassify("wait-stats status reset") == DebugRoKind::Denied);
}
