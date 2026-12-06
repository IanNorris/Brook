#pragma once

#include <stdint.h>

namespace brook::debug_pairing {

constexpr uint64_t MaxMonotonicValue = ~uint64_t{0};

constexpr uint64_t CodeLifetimeMs = 10 * 60 * 1000;
constexpr uint64_t AttemptLifetimeMs = 15 * 1000;
constexpr uint64_t FailedAttemptDelayMs = 1000;
constexpr unsigned MaxAttempts = 3;

enum class CodeState : uint8_t { Absent, Showing, InProgress, Enrolling };
enum class AttemptOutcome : uint8_t { Failed, ProofVerified };
enum class InstallPolicy : uint8_t { Fresh, Legacy, Local };
enum class PolicyRead : uint8_t { Missing, Valid, Invalid };

struct ListenerPlan {
    bool pairing = false;
    bool legacyOperators = false;
    bool pairedOperators = false;
};

// Inputs come from the authenticated boot policy and the checked local
// controller, never from a network request. A local disable overrides both
// listeners immediately, before the controller acknowledges persistence.
constexpr ListenerPlan SelectListeners(InstallPolicy policy, bool locallyEnabled, bool codeActive,
                                       bool pakeReady, bool pairedIdentityReady,
                                       bool usableOperatorKeys, bool disableInProgress)
{
    if (disableInProgress || policy == InstallPolicy::Fresh) return {};
    if (policy == InstallPolicy::Legacy)
        return {locallyEnabled && codeActive && pakeReady && pairedIdentityReady, usableOperatorKeys, false};
    if (!locallyEnabled || !pairedIdentityReady) return {};
    return {codeActive && pakeReady, false, usableOperatorKeys};
}

// One worker owns both close and publication. Revocation fences new
// dispatch immediately, including an in-flight bind; a new worker does
// not receive a generation until the old socket owner acknowledges close.
enum class ListenerState : uint8_t { Stopped, Starting, Listening, Closing };

class ListenerLifetime {
public:
    uint64_t Begin()
    {
        if (state_ != ListenerState::Stopped || generation_ == MaxMonotonicValue) return 0;
        state_ = ListenerState::Starting;
        return ++generation_;
    }

    bool Publish(uint64_t generation)
    {
        if (!Owns(generation) || state_ != ListenerState::Starting) return false;
        state_ = ListenerState::Listening;
        return true;
    }

    uint64_t Revoke()
    {
        if (state_ == ListenerState::Stopped) return 0;
        state_ = ListenerState::Closing;
        return generation_;
    }

    bool Released(uint64_t generation)
    {
        if (!Owns(generation)) return false;
        state_ = ListenerState::Stopped;
        return true;
    }

    bool MayDispatch(uint64_t generation) const
    {
        return Owns(generation) && state_ == ListenerState::Listening;
    }

private:
    bool Owns(uint64_t generation) const
    {
        return generation && generation == generation_ && state_ != ListenerState::Stopped;
    }

    uint64_t generation_ = 0;
    ListenerState state_ = ListenerState::Stopped;
};

// Only missing local policy on an independently recognized legacy install
// preserves embedded enrollment. Invalid or unreadable local state fails closed.
constexpr InstallPolicy SelectInstallPolicy(PolicyRead local, bool existingLegacyInstall)
{
    if (local == PolicyRead::Valid) return InstallPolicy::Local;
    if (local == PolicyRead::Missing && existingLegacyInstall) return InstallPolicy::Legacy;
    return InstallPolicy::Fresh;
}

// The prompt owner records the first frame on which approval is visible.
// Do not pass this result through a user-facing API or accept caller-supplied
// event metadata. The compositor evaluates it from the actual seat event.
constexpr bool IsLocalApproval(bool visible, bool localDevice, uint64_t after, uint64_t sequence)
{
    return visible && localDevice && sequence > after;
}

struct Attempt {
    uint64_t generation = 0;
    unsigned number = 0;
    explicit constexpr operator bool() const { return generation && number; }
};

class Window {
public:
    // Owner serializes access. A local controller generates the new secret
    // before Open and wipes it when Showing/InProgress changes to Absent or
    // Enrolling. The pure lifecycle never owns or copies code bytes.
    bool Open(uint64_t now)
    {
        if (state_ == CodeState::Enrolling || generation_ == MaxMonotonicValue ||
            now > MaxMonotonicValue - CodeLifetimeMs)
            return false;
        ++generation_;
        attempts_ = 0;
        codeDeadline_ = now + CodeLifetimeMs;
        notBefore_ = now;
        attemptDeadline_ = 0;
        state_ = CodeState::Showing;
        return true;
    }

    // A close/disable must be serialized with the durable enrollment write.
    // The controller finishes the in-progress commit before serving a close.
    bool Close()
    {
        if (state_ == CodeState::Enrolling) return false;
        Clear();
        return true;
    }

    void Tick(uint64_t now)
    {
        if (state_ != CodeState::Showing && state_ != CodeState::InProgress) return;
        if (now >= codeDeadline_) Clear();
        else if (state_ == CodeState::InProgress && now >= attemptDeadline_) Fail(now);
    }

    Attempt Begin(uint64_t now)
    {
        Tick(now);
        if (state_ != CodeState::Showing || now < notBefore_) return {};
        // Charge a guess before issuing any server PAKE message. An abandoned
        // exchange cannot return the reserved attempt to the same code.
        ++attempts_;
        const uint64_t remaining = codeDeadline_ - now;
        attemptDeadline_ = remaining < AttemptLifetimeMs ? codeDeadline_ : now + AttemptLifetimeMs;
        state_ = CodeState::InProgress;
        return {generation_, attempts_};
    }

    // ProofVerified is internal and is only reachable after the PAKE engine
    // authenticates the complete peer/binding transcript. A valid proof
    // consumes the code before any asynchronous storage work.
    bool FinishAttempt(Attempt attempt, AttemptOutcome outcome, uint64_t now)
    {
        Tick(now);
        if (!Matches(attempt, CodeState::InProgress)) return false;
        if (outcome == AttemptOutcome::Failed) Fail(now);
        else state_ = CodeState::Enrolling;
        return true;
    }

    // If persistence failed, the code still cannot be used again. Neither
    // this method nor proof verification publishes any bridge operators.
    bool FinishEnrollment(Attempt attempt)
    {
        if (!Matches(attempt, CodeState::Enrolling)) return false;
        Clear();
        return true;
    }

    CodeState State() const { return state_; }
    uint64_t Generation() const { return generation_; }
    uint64_t RemainingMs(uint64_t now) const
    {
        return (state_ == CodeState::Showing || state_ == CodeState::InProgress) &&
               now < codeDeadline_ ? codeDeadline_ - now : 0;
    }
    bool PairingListenerAllowed(uint64_t now) const
    {
        return RemainingMs(now) != 0;
    }

private:
    bool Matches(Attempt attempt, CodeState state) const
    {
        return state_ == state && attempt.generation == generation_ &&
               attempt.number && attempt.number == attempts_;
    }

    void Fail(uint64_t now)
    {
        if (attempts_ == MaxAttempts) {
            Clear();
        } else {
            attemptDeadline_ = 0;
            const uint64_t remaining = codeDeadline_ - now;
            notBefore_ = remaining < FailedAttemptDelayMs ? codeDeadline_ : now + FailedAttemptDelayMs;
            state_ = CodeState::Showing;
        }
    }

    void Clear()
    {
        state_ = CodeState::Absent;
        codeDeadline_ = notBefore_ = attemptDeadline_ = 0;
        attempts_ = 0;
    }

    CodeState state_ = CodeState::Absent;
    uint64_t generation_ = 0;
    uint64_t codeDeadline_ = 0;
    uint64_t notBefore_ = 0;
    uint64_t attemptDeadline_ = 0;
    unsigned attempts_ = 0;
};

} // namespace brook::debug_pairing
