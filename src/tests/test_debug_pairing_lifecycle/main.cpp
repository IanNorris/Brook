#include <cassert>
#include <cstdio>
#include "update/debug_pairing_lifecycle.h"

using namespace brook::debug_pairing;

static void TestBootstrapPolicy()
{
    assert(SelectInstallPolicy(PolicyRead::Missing, false) == InstallPolicy::Fresh);
    assert(SelectInstallPolicy(PolicyRead::Missing, true) == InstallPolicy::Legacy);
    assert(SelectInstallPolicy(PolicyRead::Invalid, true) == InstallPolicy::Fresh);
    assert(SelectInstallPolicy(PolicyRead::Valid, true) == InstallPolicy::Local);
    assert(!IsLocalApproval(false, true, 20, 21));
    assert(!IsLocalApproval(true, false, 20, 21));
    assert(!IsLocalApproval(true, true, 20, 20));
    assert(IsLocalApproval(true, true, 20, 21));
}

static void TestListenerPolicy()
{
    const auto off = [](ListenerPlan plan) { return !plan.pairing && !plan.legacyOperators && !plan.pairedOperators; };
    assert(off(SelectListeners(InstallPolicy::Fresh, true, true, true, true, true, false)));
    assert(off(SelectListeners(InstallPolicy::Local, false, true, true, true, true, false)));
    assert(off(SelectListeners(InstallPolicy::Local, true, true, true, false, true, false)));
    assert(off(SelectListeners(InstallPolicy::Local, true, true, true, true, true, true)));
    assert(off(SelectListeners(InstallPolicy::Local, true, false, true, true, false, false)));
    assert(off(SelectListeners(InstallPolicy::Local, true, true, false, true, false, false)));

    auto pending = SelectListeners(InstallPolicy::Local, true, true, true, true, false, false);
    assert(pending.pairing && !pending.pairedOperators && !pending.legacyOperators);
    auto restarted = SelectListeners(InstallPolicy::Local, true, false, false, true, true, false);
    assert(!restarted.pairing && restarted.pairedOperators && !restarted.legacyOperators);
    auto legacy = SelectListeners(InstallPolicy::Legacy, false, false, false, false, true, false);
    assert(!legacy.pairing && legacy.legacyOperators && !legacy.pairedOperators);
    auto migration = SelectListeners(InstallPolicy::Legacy, true, true, true, true, true, false);
    assert(migration.pairing && migration.legacyOperators && !migration.pairedOperators);
    assert(off(SelectListeners(InstallPolicy::Legacy, false, false, false, false, true, true)));
}

static void TestListenerTeardown()
{
    ListenerLifetime listener;
    assert(!listener.MayDispatch(0) && !listener.Revoke());
    auto canceled = listener.Begin();
    assert(canceled && !listener.MayDispatch(canceled));
    assert(listener.Revoke() == canceled);
    assert(!listener.Publish(canceled) && !listener.Begin());
    assert(listener.Released(canceled));

    auto running = listener.Begin();
    assert(running && running != canceled);
    assert(!listener.Released(canceled) && !listener.Publish(canceled));
    assert(listener.Publish(running) && listener.MayDispatch(running));
    assert(listener.Revoke() == running && !listener.MayDispatch(running));
    assert(!listener.Released(canceled) && !listener.Begin());
    assert(listener.Released(running) && !listener.MayDispatch(running));
    auto replacement = listener.Begin();
    assert(replacement && !listener.MayDispatch(running));
    assert(!listener.Released(running) && listener.Publish(replacement));
}

static void TestExpiryAndDisable()
{
    Window code;
    assert(code.State() == CodeState::Absent && !code.PairingListenerAllowed(0));
    assert(!code.Begin(0));
    assert(code.Open(10));
    assert(code.RemainingMs(10) == CodeLifetimeMs);
    assert(code.PairingListenerAllowed(10));
    auto late = code.Begin(10 + CodeLifetimeMs - 1);
    assert(late);
    assert(!code.FinishAttempt(late, AttemptOutcome::ProofVerified, 10 + CodeLifetimeMs));
    assert(code.State() == CodeState::Absent && !code.PairingListenerAllowed(10 + CodeLifetimeMs));
    assert(!code.Open(MaxMonotonicValue));
    assert(code.Open(2000000));
    auto pending = code.Begin(2000001);
    assert(pending && code.Close());
    assert(!code.PairingListenerAllowed(2000002));
    assert(!code.FinishAttempt(pending, AttemptOutcome::ProofVerified, 2000002));
}

static void TestThreeAttempts()
{
    Window code;
    assert(code.Open(10));
    auto abandoned = code.Begin(11);
    assert(abandoned && abandoned.number == 1);
    assert(!code.Begin(11));
    const auto expiry = 11 + AttemptLifetimeMs;
    code.Tick(expiry);
    assert(!code.Begin(expiry + FailedAttemptDelayMs - 1));
    auto second = code.Begin(expiry + FailedAttemptDelayMs);
    assert(second && second.number == 2);
    assert(!code.FinishAttempt(abandoned, AttemptOutcome::ProofVerified, expiry + FailedAttemptDelayMs));
    auto now = expiry + FailedAttemptDelayMs + 1;
    assert(code.FinishAttempt(second, AttemptOutcome::Failed, now));
    assert(!code.Begin(now));
    now += FailedAttemptDelayMs;
    auto third = code.Begin(now);
    assert(third && third.number == 3);
    assert(code.FinishAttempt(third, AttemptOutcome::Failed, now + 1));
    assert(code.State() == CodeState::Absent && !code.PairingListenerAllowed(now + 1));
    assert(!code.Begin(now + FailedAttemptDelayMs));
}

static void TestProofAndRegeneration()
{
    Window code;
    assert(code.Open(10));
    auto old = code.Begin(11);
    assert(old && code.Open(12));
    auto current = code.Begin(13);
    assert(current && old.generation != current.generation);
    assert(!code.FinishAttempt(old, AttemptOutcome::ProofVerified, 14));
    assert(code.FinishAttempt(current, AttemptOutcome::ProofVerified, 14));
    assert(code.State() == CodeState::Enrolling && !code.PairingListenerAllowed(14));
    assert(!code.Open(15) && !code.Close());
    assert(!code.FinishAttempt(current, AttemptOutcome::ProofVerified, 15));
    assert(!code.FinishEnrollment(old));
    assert(code.FinishEnrollment(current));
    assert(!code.FinishEnrollment(current) && !code.Begin(16));
    assert(code.Open(17));
    assert(code.Begin(18));
}

int main()
{
    TestBootstrapPolicy();
    TestListenerPolicy();
    TestListenerTeardown();
    TestExpiryAndDisable();
    TestThreeAttempts();
    TestProofAndRegeneration();
    std::puts("DEBUG_PAIRING_LIFECYCLE_PASS local origin, legacy, listener policy, expiry, three attempts, replay");
}
